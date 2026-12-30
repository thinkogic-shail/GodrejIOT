USE [GodrejUATDB]
GO
/****** Object:  StoredProcedure [dbo].[GetMachineStatusData]    Script Date: 30-12-2026 19:25:10 ******/
SET ANSI_NULLS ON
GO
SET QUOTED_IDENTIFIER ON
GO



ALTER PROCEDURE [dbo].[GetMachineStatusData]
    @MachineId INT = NULL,
    @UniqueCode NVARCHAR(100) = NULL,
    @ErrorLevel NVARCHAR(100) = NULL,
    @ErrorNo NVARCHAR(100) = NULL,
    @ErrorName NVARCHAR(255) = NULL,
    @StatusDateTime DATETIME = NULL,
    @RequestType NVARCHAR(50) = NULL,
    @ButtonNo NVARCHAR(100) = '0',
    @EmployeeCode NVARCHAR(255) = '',
    @EmployeeName NVARCHAR(100) = '',
    @CardNo NVARCHAR(255) = '',
    @FacilityCode NVARCHAR(100) = '',
    @IssueType NVARCHAR(255) = '',
    @RequestId NVARCHAR(100) = NULL
AS
BEGIN
    SET NOCOUNT ON;
    SET XACT_ABORT ON;

    -- Optional for existing clients; echo the normalized ID on every result path.
    SET @RequestId = NULLIF(LTRIM(RTRIM(@RequestId)), N'');

    DECLARE @IsHeartbeat BIT =
    CASE
        WHEN UPPER(LTRIM(RTRIM(ISNULL(@ErrorName, ''))))
             IN ('HEARTBEAT', 'BOOT_HEARTBEAT')
        THEN 1
        ELSE 0
    END;


    DECLARE @ScreenSaverId INT = 0;
    DECLARE @ManufacturerSerialNo VARCHAR(255) = '';
    DECLARE @DownloadStatus INT = 2;
    DECLARE @ScreenSaverOnOff INT = 1;

    DECLARE @LastErrorLevel VARCHAR(2);
    DECLARE @LastErrorNo VARCHAR(2);

    DECLARE @ShouldInsert BIT = 0;
    DECLARE @ResetError BIT = 0;

    DECLARE @Message NVARCHAR(255) = '';
    DECLARE @ResponseCode NVARCHAR(10) = '00';

    DECLARE @LockResult INT = 0;
    DECLARE @LockResource NVARCHAR(255);
    DECLARE @StatisticsFound BIT = 0;
    DECLARE @MachineFound BIT = 0;

    DECLARE @CurrentDateTime DATETIME = GETDATE();

    -- Validate RequestType
    IF ISNULL(@RequestType, '') <> 'Status'
    BEGIN
        SELECT
            '01' AS ErrorCode,
            'Invalid Request Type.' AS ErrorMessage,
            'Status' AS RequestType,
            @RequestId AS RequestId;
        RETURN;
    END;

    -- Normalize ErrorLevel and ErrorNo
    -- Accepts 0, 1, 2 as well as 00, 01, 02
    IF @ErrorLevel IS NULL
       OR @ErrorNo IS NULL
       OR LEN(LTRIM(RTRIM(@ErrorLevel))) NOT BETWEEN 1 AND 2
       OR LEN(LTRIM(RTRIM(@ErrorNo))) NOT BETWEEN 1 AND 2
       OR LTRIM(RTRIM(@ErrorLevel)) LIKE '%[^0-9]%'
       OR LTRIM(RTRIM(@ErrorNo)) LIKE '%[^0-9]%'
    BEGIN
        SELECT
            '01' AS ErrorCode,
            'Invalid ErrorLevel or ErrorNo.' AS ErrorMessage,
            'Status' AS RequestType,
            @RequestId AS RequestId;
        RETURN;
    END;

    SET @ErrorLevel =
        RIGHT('00' + LTRIM(RTRIM(@ErrorLevel)), 2);

    SET @ErrorNo =
        RIGHT('00' + LTRIM(RTRIM(@ErrorNo)), 2);

    -- Resolve MachineId and settings
    IF ISNULL(@MachineId, 0) = 0
    BEGIN
        SELECT TOP 1
            @MachineId = MachineId,
            @ScreenSaverId = ISNULL(ScreenSaverId, 0),
            @ManufacturerSerialNo =
                ISNULL(ManufacturerSerialNo, ''),
            @DownloadStatus = ISNULL(DownloadStatus, 2),
            @ScreenSaverOnOff = ISNULL(ScreenSaverOnOff, 1),
            @MachineFound = 1
        FROM dbo.Machine
        WHERE UniqueQRCode = @UniqueCode;
    END
    ELSE
    BEGIN
        SELECT TOP 1
            @ScreenSaverId = ISNULL(ScreenSaverId, 0),
            @ManufacturerSerialNo =
                ISNULL(ManufacturerSerialNo, ''),
            @DownloadStatus = ISNULL(DownloadStatus, 2),
            @ScreenSaverOnOff = ISNULL(ScreenSaverOnOff, 1),
            @MachineFound = 1
        FROM dbo.Machine
        WHERE MachineId = @MachineId;
    END;

    IF @MachineFound = 0
    BEGIN
        SELECT
            '01' AS ErrorCode,
            'Invalid MachineId or UniqueCode.' AS ErrorMessage,
            'Status' AS RequestType,
            @RequestId AS RequestId;
        RETURN;
    END;

    BEGIN TRY

        BEGIN TRANSACTION;

        -- Prevent concurrent processing for same machine
        SET @LockResource =
            'MachineStatus_' + CAST(@MachineId AS VARCHAR(20));

        EXEC @LockResult = sys.sp_getapplock
            @Resource = @LockResource,
            @LockMode = 'Exclusive',
            @LockOwner = 'Transaction',
            @LockTimeout = 3000;

        IF @LockResult < 0
        BEGIN
            SET @ResponseCode = '01';
            SET @Message = 'Machine status processing busy.';
        END
        ELSE
        BEGIN

            -- Read latest error
            SELECT
                @LastErrorLevel = LastErrorLevel,
                @LastErrorNo = LastErrorNo,
                @StatisticsFound = 1
            FROM dbo.MachineStatistics
            WHERE MachineId = @MachineId;

            IF @StatisticsFound = 0
            BEGIN
                SET @ResponseCode = '01';
                SET @Message = 'MachineStatistics record not found.';
            END
            ELSE
            BEGIN

                -- ErrorLevel 00: Always insert + reset
                IF @ErrorLevel = '00'
                BEGIN
                    SET @ShouldInsert = 1;
                    SET @ResetError = 1;
                END

                -- Machine Ready (04/01): Reset only
                ELSE IF @ErrorLevel = '04'
                     AND @ErrorNo = '01'
                BEGIN
                    SET @ShouldInsert = 0;
                    SET @ResetError = 1;
                END

                -- ErrorLevel 01, 02, 03:
                -- Insert only when error changes
                ELSE IF @ErrorLevel IN ('01', '02', '03')
                BEGIN
                    IF ISNULL(@LastErrorLevel, '') <> @ErrorLevel
                       OR ISNULL(@LastErrorNo, '') <> @ErrorNo
                    BEGIN
                        SET @ShouldInsert = 1;
                    END;
                END;

                -- Insert only meaningful transactions
                IF @ShouldInsert = 1
                BEGIN
                    INSERT INTO dbo.Transactions
                    (
                        MachineId,
                        StatusDateTime,
                        ErrorLevel,
                        ErrorNo,
                        ErrorName,
                        ButtonNo,
                        EmployeeCode,
                        EmployeeName,
                        CardNo,
                        FacilityCode,
                        IssueType
                    )
                    VALUES
                    (
                        @MachineId,
                        @StatusDateTime,
                        @ErrorLevel,
                        @ErrorNo,
                        @ErrorName,
                        @ButtonNo,
                        @EmployeeCode,
                        @EmployeeName,
                        @CardNo,
                        @FacilityCode,
                        @IssueType
                    );


                     IF EXISTS (
                        SELECT 1
                        FROM dbo.ErrorBreakDownMapping AS mapping
                        WHERE mapping.AutoCreateBreakdown = 1
                          AND RIGHT('00' + LTRIM(RTRIM(mapping.ErrorLevel)), 2) = @ErrorLevel
                          AND RIGHT('00' + LTRIM(RTRIM(mapping.ErrorNo)), 2) = @ErrorNo
                    )
                    BEGIN
                        INSERT INTO dbo.BreakdownCreationTask
                        (
                            MachineId,
                            StatusDateTime,
                            ErrorLevel,
                            ErrorNo,
                            IsProcess,
                            RetryCount
                        )
                        VALUES
                        (
                            @MachineId,
                            @StatusDateTime,
                            @ErrorLevel,
                            @ErrorNo,
                            0,
                            0
                        );
                    END;



                    SET @Message =
                        'Successfully Inserted Record.';
                END
                ELSE
                BEGIN
                    SET @Message =
                        'Skipped Record. No insertion required.';
                END;

                -- Always update LastConnectedDateTime
                -- Also maintain latest error state
                UPDATE dbo.MachineStatistics
                SET
                    LastConnectedDateTime =
                        CASE
                            WHEN LastConnectedDateTime IS NULL
                                 OR LastConnectedDateTime <
                                    @CurrentDateTime
                            THEN @CurrentDateTime
                            ELSE LastConnectedDateTime
                        END,
                     StatusDateTime = @StatusDateTime,

                    LastErrorLevel =
                        CASE
                            WHEN @ResetError = 1
                                THEN NULL
                            WHEN @ShouldInsert = 1
                                 AND @ErrorLevel IN
                                     ('01', '02', '03')
                                THEN @ErrorLevel
                            ELSE LastErrorLevel
                        END,

                    LastErrorNo =
                        CASE
                            WHEN @ResetError = 1
                                THEN NULL
                            WHEN @ShouldInsert = 1
                                 AND @ErrorLevel IN
                                     ('01', '02', '03')
                                THEN @ErrorNo
                            ELSE LastErrorNo
                        END

                WHERE MachineId = @MachineId;

            END;
        END;

        IF @ResponseCode = '00'
            COMMIT TRANSACTION;
        ELSE
            ROLLBACK TRANSACTION;

    END TRY
    BEGIN CATCH

        IF @@TRANCOUNT > 0
            ROLLBACK TRANSACTION;

        IF ERROR_NUMBER() IN (2601, 2627)
        BEGIN
            SET @ResponseCode = '00';
            SET @Message = 'Duplicate Record. Skipped.';
        END
        ELSE
        BEGIN
            SET @ResponseCode = '01';
            SET @Message = LEFT(ERROR_MESSAGE(), 255);
        END;

    END CATCH;

    -- Existing fields/order and HB semantics are preserved; correlation is optional.
    SELECT
    CASE
        WHEN @IsHeartbeat = 1 AND @ResponseCode = '00'
            THEN 'HB'
        ELSE @ResponseCode
    END AS ErrorCode,

    (
        CASE
            WHEN @IsHeartbeat = 1 AND @ResponseCode = '00'
                THEN 'Heartbeat processed.'
            ELSE ISNULL(@Message, '')
        END
        + '|' + CAST(@ScreenSaverId AS VARCHAR(20))
        + '|' + CAST(@DownloadStatus AS VARCHAR(20))
        + '|' + ISNULL(@ManufacturerSerialNo, '')
        + '|' + CAST(@ScreenSaverOnOff AS VARCHAR(20))
    ) AS ErrorMessage,

    'Status' AS RequestType,
    @RequestId AS RequestId;
END;
